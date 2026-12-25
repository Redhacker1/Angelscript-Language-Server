shared abstract class SceneNode : BaseScriptedSceneNode
{
    SceneNode()
    {
        // Create a native SceneNode proxy for this scripted SceneNode
        internal_AddNodeProxy(this);
    }

    SceneNode(ISceneNode@ parent, int ID, vector3df position, vector3df rotation, vector3df scale)
    {

        // Create a native SceneNode proxy for this scripted SceneNode
        internal_AddNodeProxy(this);

        setPosition(position);
        setRotation(rotation);
        setScale(scale);
        setID(ID);

        if(parent !is null)
            setParent(parent);
    }


    ~SceneNode()
    {
        internal_DelNodeProxy(this);
    }

    void render()
    {

    }

    void onFrame(uint timeMs)
    {

    }

    void onFixedUpdate(uint timeMs)
    {

    }

}