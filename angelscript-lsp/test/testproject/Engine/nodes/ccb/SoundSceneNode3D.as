enum EPlayMode
{
    Nothing = 0,
    Random,
    Looping,
    Once
};

using namespace Engine::Audio;

class SoundSceneNode3D : SceneNode, ISerializable
{
    SoundSceneNode3D(ISceneNode@ parent, int ID)
    {
        super(parent, ID, vector3df(0, 0, 0), vector3df(0, 0, 0), vector3df(1, 1, 1));
        setAutomaticCulling(ENodeCullingMode::Off);
        
        minDistance = 100.0f; // a usual good value for irrlicht engine applications
	    Volume = 1.0f;

        maxDistance = -1.0f;
        
        playMode = EPlayMode::Looping;
        TimeDelayFinished = 0;
        deleteWhenFinished = false;
    
        playAs2D = false;
        MaxTimeMsInterval = 5000;
        MinTimeMsInterval = 1000;

        PlayCount = 0;

        float r = 2.5f;

        BoundingBox.MinEdge = vector3df(-r, -r, -r);
	    BoundingBox.MaxEdge = vector3df(r, r, r);
    }

    void onFrame(uint timeMs)
    {

        bool completedSound = (Sound.RemainingTime() < lastProgressTime) || (Sound.RemainingTime() == 0.0f);
        if (@Sound != null && !soundCompletedLastFrame)
        {
            lastProgressTime = Sound.RemainingTime();
            if (completedSound  && !soundCompletedLastFrame)
            {
                PlayCount++;
                soundCompletedLastFrame = true;
            }
        }

        if(soundCompletedLastFrame)
        {
            soundCompletedLastFrame = false;
        }

        if (@Sound != null && !playAs2D)
        {
		    //Sound.SetPosition(pos);
        }

        switch(playMode)
        {
            case EPlayMode::Nothing:
            {
                return; // do nothing
            }
            case EPlayMode::Random:
            {
                if (@Sound != null && completedSound)
                {
                    int delta = MaxTimeMsInterval - MinTimeMsInterval;
                    if (delta < 2)
					    delta = 2;

                    TimeDelayFinished = timeMs + (random.NextInt() % delta) + MinTimeMsInterval;
                }
                else if((@Sound == null) && (TimeDelayFinished == 0 || timeMs > TimeDelayFinished))
                {
                    // play new sound
                    if (Filename.length() > 0)
                    {
                        Sound.Restart();
                    }
                }
                break;
            }
            case EPlayMode::Looping:
                break;
            case EPlayMode::Once:
            {
                if(PlayCount > 0)
                {
                    if (deleteWhenFinished)
                    {
                        setParent(null);
                        this.remove();
                    }
                    else
                    {
                        if (@Sound != null)
                        {
                            Sound.Pause();
                            Sound.Restart();
                        }
                    }
                }
            }
                break;
        }
    }

    void serialize(FlaceSerializer@ serializer)
    {
        serializer.WriteBox(BoundingBox);

        // ensure filename is absolute like the textures
        const string abspath = "";//io::CFileSystem::static_getAbsolutePath(SoundFileName);

        if (!abspath.isEmpty())
        {
            serializer.WriteDataFileRefFromFilename(abspath, EmbeddedFileFlags::Sound);
        }
        else
            serializer.WriteDataFileRefFromFilename(Filename, EmbeddedFileFlags::Sound);

        serializer.WriteF32(minDistance);
        serializer.WriteF32(maxDistance);
        serializer.WriteS32(int(playMode));
        serializer.WriteBool(deleteWhenFinished);
        serializer.WriteS32(MaxTimeMsInterval);
        serializer.WriteS32(MinTimeMsInterval);
        serializer.WriteF32(Volume);
        serializer.WriteBool(playAs2D);
        serializer.WriteS32(0); // for future use
    }

    void deserialize(FlaceDeserializer@ deserializer)
    {
        BoundingBox = deserializer.ReadBox();
        Filename = deserializer.ReadFileRef();
        minDistance = deserializer.ReadF32();
        maxDistance = deserializer.ReadF32();
        playMode = EPlayMode(deserializer.ReadS32());
        deleteWhenFinished = deserializer.ReadBool();
        MaxTimeMsInterval = deserializer.ReadS32();
        MinTimeMsInterval = deserializer.ReadS32();
        Volume = deserializer.ReadF32();
        playAs2D = deserializer.ReadBool();
        deserializer.ReadS32(); // for future use
    }



    private bool soundCompletedLastFrame = false;
    private float lastProgressTime = 0;
    protected EPlayMode playMode;


    string Filename
    {
        get 
        { 
            return SoundFileName; 
        }
        set 
        { 
            SoundFileName = value; 
            if (@Sound != null)
            {
                Sound.Pause();
            }
            SoundAsset asset = GetSoundAssetFromPath(SoundFileName);

            SoundInstance3D@ instance = PlaySound3D(asset, getAbsolutePosition());
            instance.setAttenuationModel(AttenuationModel::None);
            @Sound = instance;

        }
    }

    private string SoundFileName;

    ISoundInstance@ Sound;

    float minDistance;
    float maxDistance;

    uint TimeDelayFinished;
    bool deleteWhenFinished;
    int MaxTimeMsInterval;
    int MinTimeMsInterval;

    int PlayCount;

    float Volume;

    bool playAs2D;

    Random random = Random();

}