ISceneNode@ CreateSceneNode()
{
    return null;
}


int LightID = 1751608422;

using namespace irrlicht::Nodes;
using namespace IrrAPI::Time;

ISceneNode@ DeserializeSceneNode(NativeNodeInformation &in nodeInfo, FlaceDeserializer@ deserializer)
{
    ISceneNode@ outNode = null;
    if(nodeInfo.Type == LightID)
    {

        print("Deserializing light node");
        // Deserialize light node here
        @outNode = LightSceneNode(nodeInfo, deserializer);
    }
    else if (nodeInfo.Type == int(NodeType::Path))
    {
        PathSceneNode@ path = PathSceneNode(nodeInfo.Parent, nodeInfo.ID);
        path.setPosition(nodeInfo.Position);
        @outNode = path;
    }


    if(@outNode != null && @nodeInfo.Parent != null)
    {
        outNode.setVisible(nodeInfo.Visible);
        outNode.setParent(nodeInfo.Parent);
    }

    return outNode;
}

const int EFAT_ROTATION = 100;
const int EFAT_FLY_STRAIGHT = 101;
const int EFAT_FLY_CIRCLE = 102;
const int EFAT_COLLISION_RESPONSE = 103;
const int EFAT_CAMERA_FPS = 104;
const int EFAT_FOLLOW_PATH = 106;
const int EFAT_TIMER = 111;
const int EFAT_ON_KEY_PRESS = 112;
const int EFAT_GAME_AI = 113;
const int EFAT_CAMERA_3RD_PERSON = 114;
const int EFAT_KEYBOARD_CONTROLLED = 115;
const int EFAT_ON_FIRST_FRAME = 116;
const int EFAT_RIGID_PHYSICS_BODY = 118;

IAnimator@ createFlaceAnimator(const int type, IrrAPI::SceneSystem::SceneManager@ newManager)
{
    print("Creating flace animator of type: " + toString(type));

    IAnimator@ animator = null;
    if(type == EFAT_ROTATION)
    {
        // Create and assign a rotation animator here
        @animator = AnimatorRotation(getVirtualTimeMS(), vector3df(0.3f, 0, 0));
    }
    else if(type == EFAT_FLY_STRAIGHT)
    {
        // Create and assign a fly straight animator here
        @animator = AnimatorFlyStraight(vector3df(0,0,0), vector3df(100,100,100), 10000, true, getVirtualTimeMS(), false, false, true);
    }
    else if(type == EFAT_FLY_CIRCLE)
    {
        // Create and assign a fly circle animator here
        @animator = AnimatorFlyCircle(getVirtualTimeMS(), vector3df(0,0,0), 10.0f, 0.001f, vector3df(0,1,0));
    }
    else if(type == EFAT_COLLISION_RESPONSE)
    {
        @animator = AnimatorCollisionResponse();
    }
    else if(type == EFAT_CAMERA_FPS)
    {
        @animator = AnimatorCameraFPS();
    }
    else if(type == EFAT_FOLLOW_PATH)
    {
        @animator = AnimatorFollowPath();
    }
    else if(type == EFAT_TIMER)
    {
        @animator = AnimatorTimer();
    }
    else if(type == EFAT_ON_KEY_PRESS)
    {
        @animator = AnimatorOnKeyPress();
    }
    else if(type == EFAT_GAME_AI)
    {
        @animator = AnimatorGameAI();
    }
    else if(type == EFAT_CAMERA_3RD_PERSON)
    {
        @animator = AnimatorThirdPersonCamera();
    }
    else if(type == EFAT_KEYBOARD_CONTROLLED)
    {
        @animator = AnimatorKeyboardControlled();
    }
    else if(type == EFAT_ON_FIRST_FRAME)
    {
        // Create and assign an on first frame animator here
        @animator = OnFirstFrameAnimator();
    }
    else if(type == EFAT_RIGID_PHYSICS_BODY)
    {
        @animator = AnimatorRigidPhysicsBody();
    }
    
    return animator;
}